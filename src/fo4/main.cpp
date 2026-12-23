// lodlite_fo4: Fallout 4 terrain and object LOD from the game folder as it is deployed (Vortex, a
// manual install), with no mod manager in between. For every worldspace the game draws LOD for (it
// has LODSettings\<world>.lod): the terrain .btr tile of each LOD node whose terrain texture the
// game already has, and the object .bto tiles of its LOD-bearing statics (fo4/ObjectLod), written
// to an output folder and a .zip to install as a mod. Textures are not generated: terrain tiles use
// the installed terrain LOD textures, object tiles each LOD model's own textures.
#include "BuildCache.h"
#include "LodSettings.h"
#include "TerrainTile.h"
#include "ObjectLod.h"
#include "SaveGame.h"
#include "Settings.h"
#include "Pending.h"
#include "ToolOptions.h"
#ifdef _WIN32
#include "Gui.h"
#endif
#include "esp/Format.h"
#include "esp/LoadOrder.h"
#include "material/Material.h"
#include "util/Files.h"
#include "util/Parallel.h"
#include "util/Text.h"
#include "util/ZipWriter.h"
#include "vfs/GameData.h"
#include "world/Builder.h"
#include "world/Terrain.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <format>
#include <fstream>
#include <functional>
#include <map>
#include <set>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#include <tlhelp32.h>
#include <shellapi.h>  // CommandLineToArgvW (left out by WIN32_LEAN_AND_MEAN)
#endif

namespace fs = std::filesystem;
using namespace lodlite;

namespace {

constexpr const char* kVersion = "1.2.2";
constexpr const char* kMarker = "EasyLODF4.txt";  // marks an output folder as ours, so a rerun may clear it
constexpr const char* kCanaryTexture = "textures\\terrain\\easylodf4_canary_pink.dds";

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

using Options = fo4::ToolOptions;

// Where messages go besides the log: the console, or the window's log view (set by the window).
std::function<void(const std::string&)> gEcho;

void usage()
{
	std::printf(
		"EasyLODF4 %s: Fallout 4 terrain and object LOD from your installed load order.\n"
		"The Fallout 4 version of EasyLod (lodlite, by YoucefNabil, GPL-3.0).\n\n"
		"Usage: EasyLODF4 [options]  (no options: the window)\n"
		"  --game <dir>        Fallout 4 folder (default: found through the registry / Steam)\n"
		"  --plugins <file>    plugins.txt (default: %%LOCALAPPDATA%%\\Fallout4\\plugins.txt)\n"
		"  --ini-dir <dir>     folder of Fallout4.ini (default: Documents\\My Games\\Fallout4)\n"
		"  --save <file.fos>   build for the quest state of this save (default: the newest one in Saves)\n"
		"  --no-save           read no save: quest-switched objects as the plugins say\n"
		"  --no-settlements    leave out what you built in settlements (read from the save)\n"
		"  --no-grass          no grass billboards\n"
		"  --grass-spacing N   units between grass cards (default 256; smaller is denser)\n"
		"  --grass-fullness F  how thickly each card is filled with tufts (default 1)\n"
		"  --grass-height F    grass drawn this much taller (default 1)\n"
		"  --grass-debris      also rubble, rock and plank \"grass\" kinds\n"
		"  --no-grass-carpet   no flat grass carpet on the ground under thick grass\n"
		"  --detail N          large object detail: 0 normal, 1 high (default), 2 ultra, 3 maximum\n"
		"                      (ultra and maximum also rebuild the game's own LOD of large objects)\n"
		"  --atlas-tile N      object texture sheet: largest size a texture is kept at (256, 512, 1024;\n"
		"                      default 512; 0: no sheet, each object its own full textures)\n"
		"  --out <dir>         output folder (default: \"EasyLODF4 Output\" next to the program)\n"
		"  --zip <file>        output archive (default: <out>.zip); --no-zip to skip it\n"
		"                      A rebuild of the same folder (and settings) redoes only what changed:\n"
		"                      --out \"<the installed mod's folder>\" --no-zip updates it in place\n"
		"  --full              rebuild everything (ignore what the last build of the folder made)\n"
		"  --update            update the installed mod with the window's settings (what the F4SE plugin\n"
		"                      runs after a save); --background: at below-normal priority\n"
		"  --cache <dir>       where that is remembered (default: \"EasyLODF4 Cache\" next to the program)\n"
		"  --world <EditorID>  only this worldspace (repeatable), e.g. Commonwealth\n"
		"  --threads <n>       worker threads (default: one per core)\n"
		"  --extract <list>    copy the game files named in <list> (one Data path per line, a trailing\n"
		"                      \\* for a whole folder) into a zip, with the materials and textures the\n"
		"                      meshes and materials use (default zip: \"EasyLODF4 Extract.zip\")\n"
		"  --no-terrain        leave out terrain LOD;  --no-objects  leave out object LOD\n"
		"  --no-generated      no generated LOD models for large objects that have none\n"
		"  --canary-generated  normal build, but generated LOD models are drawn pink\n"
		"  --canary-settlements normal build, but what you built in settlements is drawn pink\n"
		"  --canary-grass      normal build, but the grass billboards are drawn pink\n"
		"  --canary            test build: every generated tile is drawn bright pink, to check in game\n"
		"                      that the game uses this output (default output: \"EasyLODF4 Canary\")\n\n"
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
	if (!argv0) {
		auto self = fs::read_symlink("/proc/self/exe", ec);
		return ec ? fs::current_path() : self.parent_path();
	}
	auto p = fs::absolute(u8path(argv0), ec).parent_path();
	return ec ? fs::current_path() : p;
}

// Double-clicked in Explorer: the console closes with the program, so wait for Enter.
// A window program (no console of its own, so a double-click opens only the window). With
// options it prints to the console it was started from (a .bat or a command prompt), or to a new
// one it then waits on before closing. True when the console is its own.
bool useConsole()
{
#ifdef _WIN32
	bool own = false;
	if (!AttachConsole(ATTACH_PARENT_PROCESS)) {
		if (!AllocConsole())
			return false;
		own = true;
	}
	FILE* f = nullptr;
	freopen_s(&f, "CONOUT$", "w", stdout);
	freopen_s(&f, "CONOUT$", "w", stderr);
	freopen_s(&f, "CONIN$", "r", stdin);
	SetConsoleOutputCP(CP_UTF8);
	return own;
#else
	return false;
#endif
}

// Checks the output folder: empty, or made by us (the marker of a build, or the readme of its zip:
// an installed mod); refuses any other. Nothing is deleted up front: files are overwritten in
// place, so a mod manager's hardlinks to them stay intact, and what a build no longer makes is
// removed at the end. Without a cache for the folder, the files already in it are adopted for that.
void prepareOutput(const fs::path& out, fo4::BuildCache& cache)
{
	std::error_code ec;
	if (fs::exists(out, ec) && !fs::is_empty(out, ec)) {
		if (!fs::exists(out / kMarker, ec) && !fs::exists(out / "EasyLODF4-readme.txt", ec))
			throw std::runtime_error("output folder " + pathU8(out) + " is not empty and was not made by EasyLODF4: choose another --out");
		if (!cache.incremental())
			for (const char* sub : {"meshes", "textures"}) {
				if (!fs::is_directory(out / sub, ec))
					continue;
				for (auto it = fs::recursive_directory_iterator(out / sub, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec))
					if (it->is_regular_file(ec)) {
						std::string rel = pathU8(fs::relative(it->path(), out, ec));
						std::replace(rel.begin(), rel.end(), '/', '\\');
						cache.adopt(rel);
					}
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

// Data paths a mesh names: materials (shader names) and textures, found as plain strings in the file.
std::vector<std::string> meshReferences(const std::vector<uint8_t>& bytes)
{
	std::vector<std::string> out;
	std::string run;
	auto flush = [&] {
		// NIF strings are length-prefixed: the next string's length byte may be printable and end up
		// glued after the name, so the name ends at its extension.
		std::string l = lower(run);
		run.clear();
		size_t cut = std::string::npos;
		for (const char* e : {".bgsm", ".bgem", ".dds"})
			if (const size_t at = l.rfind(e); at != std::string::npos && (cut == std::string::npos || at + std::strlen(e) > cut))
				cut = at + std::strlen(e);
		if (cut == std::string::npos)
			return;
		l.resize(cut);
		auto ends = [&](const char* e) { const size_t n = std::strlen(e); return l.size() > n && l.compare(l.size() - n, n, e) == 0; };
		if (ends(".bgsm") || ends(".bgem")) {
			std::string m = vfs::normalizePath(l);
			if (const size_t at = ("\\" + m).find("\\materials\\"); at != std::string::npos)
				m = m.substr(at);  // an absolute build path that runs through Data\Materials
			out.push_back(m.rfind("materials\\", 0) == 0 ? m : "materials\\" + m);
		} else if (ends(".dds"))
			out.push_back(material::textureDataPath(l));
	};
	for (uint8_t c : bytes) {
		if (c >= 0x20 && c < 0x7F)
			run.push_back(char(c));
		else if (!run.empty())
			flush();
	}
	if (!run.empty())
		flush();
	return out;
}

// --extract: the files of a list, and what their meshes and materials use, into one zip, read the
// way the game reads them (loose files over archives, BA2 textures with their DDS header).
int extract(const vfs::GameData& data, const Options& opt, const std::function<void(const std::string&)>& say)
{
	std::ifstream in(opt.extractList);
	if (!in)
		throw std::runtime_error("cannot read " + pathU8(opt.extractList));
	std::vector<std::string> queue;
	std::set<std::string> seen;
	std::vector<std::string> missing;
	// "#no-textures" in the list: textures the listed files use are named in the report, not copied
	// (full-size textures of full models would make the zip too large to upload).
	bool copyTextures = true;
	std::string texturesNamed;
	auto want = [&](const std::string& path, bool listed) {
		if (path.empty() || !seen.insert(path).second)
			return;
		if (!copyTextures && !listed && path.ends_with(".dds")) {
			texturesNamed += path + "\t" + (data.stamp(path) ? data.origin(path) : std::string("(not installed)")) + "\n";
			return;
		}
		if (!data.stamp(path)) {
			if (listed)
				missing.push_back(path);
			return;
		}
		queue.push_back(path);
	};
	std::string line;
	while (std::getline(in, line)) {
		while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t'))
			line.pop_back();
		const size_t start = line.find_first_not_of(" \t");
		if (start != std::string::npos && line.compare(start, 12, "#no-textures") == 0)
			copyTextures = false;
		if (start == std::string::npos || line[start] == '#')
			continue;
		std::string p = line.substr(start);
		if (p.size() >= 2 && p.back() == '*' && (p[p.size() - 2] == '\\' || p[p.size() - 2] == '/')) {
			const std::string folder = vfs::normalizePath(p.substr(0, p.size() - 2));
			size_t n = 0;
			data.listFiles(folder, [&](const std::string& f) { want(f, false); ++n; });
			if (!n)
				missing.push_back(folder + "\\*");
		} else
			want(vfs::normalizePath(p), true);
	}
	ZipWriter zip(opt.zip);
	size_t files = 0, bytesTotal = 0;
	std::string manifest;
	for (size_t i = 0; i < queue.size(); ++i) {
		const std::string path = queue[i];
		auto bytes = data.read(path);
		if (!bytes) {
			missing.push_back(path + " (unreadable)");
			continue;
		}
		const bool nif = path.ends_with(".nif") || path.ends_with(".bto") || path.ends_with(".btr");
		if (nif)
			for (auto& r : meshReferences(*bytes))
				want(r, false);
		else if (path.ends_with(".bgsm") || path.ends_with(".bgem")) {
			if (auto m = material::parse(*bytes))
				for (const std::string* t : {&m->diffuse, &m->normal, &m->smoothSpec, &m->greyscale, &m->envmap, &m->glow, &m->innerLayer,
						 &m->wrinkles, &m->displacement, &m->envmapMask})
					want(material::textureDataPath(*t), false);
		}
		std::string name = path;
		std::replace(name.begin(), name.end(), '\\', '/');
		zip.add(name, *bytes);
		manifest += path + "\t" + data.origin(path) + "\n";
		++files;
		bytesTotal += bytes->size();
	}
	// A referenced file that is not installed is worth knowing too, but only the listed ones are errors.
	std::string report = "EasyLODF4 " + std::string(kVersion) + " extract\n\nfile\tfrom\n" + manifest;
	if (!texturesNamed.empty())
		report += "\ntextures used, not copied (#no-textures)\n" + texturesNamed;
	if (!missing.empty()) {
		report += "\nnot found:\n";
		for (auto& m : missing)
			report += m + "\n";
	}
	zip.add("EasyLODF4-extract.txt", std::span(reinterpret_cast<const uint8_t*>(report.data()), report.size()));
	zip.finish();
	for (auto& m : missing)
		say("  not found: " + m);
	say(std::format("extracted {} files ({:.1f} MB), {} not found", files, bytesTotal / 1048576.0, missing.size()));
	say("written: " + pathU8(opt.zip) + "  <- upload this");
	return 0;
}

int run(const Options& opt, FILE* log)
{
	auto say = [&](const std::string& s) {
		if (gEcho)
			gEcho(s);
		else {
			std::printf("%s\n", s.c_str());
			std::fflush(stdout);
		}
		std::fprintf(log, "%s\n", s.c_str());
		std::fflush(log);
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
	say("EasyLODF4 " + std::string(kVersion));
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
	if (!opt.extractList.empty())
		return extract(data, opt, say);
	if (data.plugins().empty())
		throw std::runtime_error("no plugins found in " + pathU8(data.dataDir()));

	std::vector<std::string> loadProblems;
	const auto lo = esp::LoadOrder::build(data.plugins(), &loadProblems);
	for (auto& p : loadProblems)
		say("  note: " + p);

	// What changes what a file looks like: a different value rebuilds everything. (What is placed,
	// the save, the mods' files: compared file by file.)
	fo4::Hasher settings;
	settings.str(kVersion);
	settings.add(opt.lodDetail), settings.add(opt.atlasTile), settings.add(opt.noGenerated), settings.add(opt.noGrass), settings.add(opt.grassDebris);
	settings.add(opt.noCarpet), settings.add(opt.grassSpacing), settings.add(opt.grassFullness), settings.add(opt.grassHeight);
	settings.add(opt.canary), settings.add(opt.canaryGenerated), settings.add(opt.canaryBuilt), settings.add(opt.canaryGrass);
	for (const auto& w : opt.worlds)
		settings.str(w);
	fo4::BuildCache cache(opt.cacheDir, opt.out, settings.h, opt.full);
	prepareOutput(opt.out, cache);
	if (cache.incremental())
		say("update: building on the last build of this folder (only what changed is rebuilt; --full rebuilds everything)");
	// Files go to the output folder as each world finishes: object LOD of a whole load order is too
	// large to hold in memory until the end. A file the last build wrote from the same inputs is kept.
	// A background update (the game may be running) writes to the holding folder; the plugin copies
	// it in when the game cannot be reading LOD. A build from the window first applies what is held.
	namespace pending = easylodf4::pending;
	const fs::path holding = pending::folderFor(opt.out);
	std::map<std::string, char> held;
	if (opt.background) {
		held = pending::readList(holding);
		std::set<std::string> written;
		for (const auto& [p, op] : held)
			if (op == 'W')
				written.insert(p);
		cache.hold(holding, written);
	}
	else if (auto a = pending::apply(opt.out); a.any())
		say(std::format("applied a background update's files: {} copied ({} new), {} removed{}", a.copied, a.added, a.removed,
			a.failed ? std::format(", {} failed", a.failed) : ""));
	size_t written = 0, busy = 0;
	auto emit = [&](std::map<std::string, std::vector<uint8_t>>& files, bool tolerant = false) {
		for (auto& [path, bytes] : files) {
			const uint64_t h = cache.inputDigest(path).value_or(fo4::hashBytes(bytes.data(), bytes.size()));
			if (cache.unchanged(path, h))
				continue;
			std::string rel = path;  // Data paths are backslash-separated; '/' works on every platform
			std::replace(rel.begin(), rel.end(), '\\', '/');
			const fs::path target = opt.background ? pending::pathOf(holding, path) : opt.out / u8path(rel);
			try {
				auto f = createFile(target, true);
				f.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
				finishFile(f, target);
			} catch (const std::exception& e) {
				// the game may have it open (an update while playing): the old file stays, and the
				// next update tries again (its record keeps the old inputs)
				if (!opt.background && !tolerant)
					throw;
				cache.keep(path);
				++busy;
				std::fprintf(log, "  not written now (in use?): %s (%s)\n", rel.c_str(), e.what());
				continue;
			}
			cache.written(path, h, bytes.size());
			if (opt.background)
				held[path] = 'W';
			++written;
		}
		files.clear();
	};

	std::optional<world::WorldModel> model;  // objects: built once, for every world
	bool currentState = false;             // its enable states are a save's
	if (!opt.noObjects) {
		world::BuildStats bs{};
		model = world::build(lo, &bs);
		say(std::format("World: {} base objects, {} static collections ({:.1f} s)", model->bases.size(), model->collections.size(), seconds()));
		fs::path save = opt.save;
		if (save.empty() && !opt.noSave && !paths.iniDir.empty())
			save = fo4::newestSave(paths.iniDir / "Saves");
		if (save.empty())
			say(opt.noSave ? "save: not read (--no-save): quest-switched objects as the plugins say"
						   : "save: none found: quest-switched objects as the plugins say (use --save <file.fos> to pick one)");
		else {
			std::string err;
			if (auto sg = fo4::readSave(save, &err)) {
				// The save's FormIDs are in its own load order: map them through plugin names.
				auto mapId = [&](uint32_t id) -> uint32_t {
					const bool light = (id >> 24) == 0xFE;
					const size_t index = light ? (id >> 12) & 0xFFF : id >> 24;
					const auto& names = light ? sg->lightPlugins : sg->fullPlugins;
					const int e = index < names.size() ? lo.find(names[index]) : -1;
					if (e < 0)
						return 0;
					const auto& entry = lo.entry(static_cast<size_t>(e));
					const uint32_t local = light ? id & 0xFFF : id & 0xFFFFFF;
					return entry.plugin.isLight() ? 0xFE000000u | (uint32_t(entry.slot) << 12) | (local & 0xFFF) : (uint32_t(entry.slot) << 24) | local;
				};
				std::unordered_map<uint32_t, uint32_t> flags;
				size_t unmapped = 0;
				for (const auto& [id, f] : sg->refFlags) {
					if (const uint32_t g = mapId(id))
						flags[g] = f;
					else
						++unmapped;
				}
				const size_t changed = world::applyCurrentFlags(*model, flags);
				// What the player built: objects made in game, outside, whose base object is one
				// LOD can draw (not dropped items, actors, ...), neither scrapped nor disabled.
				size_t builtObjects = 0;
				if (!opt.noSettlements)
					for (const auto& c : sg->created) {
						const uint32_t world = mapId(c.cell), base = mapId(c.base);
						auto wit = model->worlds.find(world);
						auto bit = model->bases.find(base);
						if (wit == model->worlds.end() || bit == model->bases.end() || (c.flags & (esp::RecFlag::Deleted | esp::RecFlag::InitiallyDisabled)))
							continue;
						world::Placement p;
						p.base = base;
						std::copy(std::begin(c.pos), std::end(c.pos), p.pos.begin());
						std::copy(std::begin(c.rot), std::end(c.rot), p.rot.begin());
						p.flags = c.flags;
						p.built = true;
						wit->second.refs.emplace(c.id, p);
						++builtObjects;
					}
				currentState = true;
				say(std::format("save: {} ({}, save {}, {}): LOD follows its quest state and scrapping ({} placed objects differ from the plugins)", pathU8(save.filename()),
					sg->player, sg->saveNumber, sg->location, changed));
				if (builtObjects)
					say(std::format("save: {} objects built in settlements", builtObjects));
				if (unmapped || sg->unreadable)
					std::fprintf(log, "  save: %zu changes from plugins no longer loaded, %zu unreadable\n", unmapped, sg->unreadable);
			} else
				say("save: " + pathU8(save) + " could not be read (" + err + "): quest-switched objects as the plugins say");
		}
	}

	std::map<std::string, std::vector<uint8_t>> files;  // Data-relative path -> bytes
	std::mutex filesMutex;
	size_t built = 0, objectTiles = 0;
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
		// Heights and water: for terrain LOD and for grass.
		std::optional<world::Terrain> terrainData;
		if (!opt.noTerrain || (model && !opt.noGrass))
			terrainData = world::Terrain::build(lo, w.id);
		if (!opt.noTerrain) {
			const auto& terrain = *terrainData;
			if (terrain.cells()) {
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
				say(std::format("{}: terrain: {} cells, {} tiles (levels {}-{}), {} skipped without an installed terrain texture ({:.1f} s)", w.editorId,
					terrain.cells(), worldBuilt, tree->minLevel, tree->maxLevel, nodes.size() - todo.size(), seconds()));
				emit(files);
			}
		}
		if (model) {
			fo4::ObjectLodStats st;
			fo4::ObjectLodOptions oo;
			oo.threads = opt.threads;
			oo.currentState = currentState;
			oo.autoLod.enabled = !opt.noGenerated;
			if (opt.canary)
				oo.diffuseOverride = kCanaryTexture;
			if (opt.canaryGenerated)
				oo.generatedDiffuseOverride = kCanaryTexture;
			if (opt.canaryBuilt)
				oo.builtDiffuseOverride = kCanaryTexture;
			oo.settlements = !opt.noSettlements;
			std::optional<world::TerrainLayers> layers;
			if (!opt.noGrass && terrainData && terrainData->cells()) {
				layers = world::TerrainLayers::build(lo, w.id);
				oo.grass.terrain = &*terrainData;
				oo.grass.layers = &*layers;
			}
			oo.grass.enabled = !opt.noGrass;
			oo.grass.spacing = opt.grassSpacing;
			oo.grass.fullness = opt.grassFullness;
			oo.grass.heightScale = opt.grassHeight;
			oo.grass.debris = opt.grassDebris;
			oo.grass.carpet = !opt.noCarpet;
			oo.atlasTile = opt.atlasTile;
			oo.cache = &cache;
			fo4::applyLodDetail(oo.autoLod, opt.lodDetail);
			if (!opt.canary)
				std::fprintf(log, "%s: large object detail %s, texture sheet %s\n", w.editorId.c_str(),
					std::array{"normal", "high", "ultra", "maximum"}[std::clamp(opt.lodDetail, 0, 3)],
					opt.atlasTile ? std::format("up to {} pixels", opt.atlasTile).c_str() : "off");
			oo.upgradeLevels = fo4::lodDetail(opt.lodDetail).upgradeLevels;
			oo.upgradeMinSize = fo4::lodDetail(opt.lodDetail).upgradeMinSize;
			oo.grass.carpetSpacing = std::max(opt.grassSpacing, 192.0f);
			if (opt.canaryGrass)
				oo.grass.diffuseOverride = kCanaryTexture;
			auto objects = fo4::buildObjectLod(*model, w.id, w.editorId, *tree, data, oo, st);
			if (st.tiles || st.keptTiles) {
				if (st.keptTiles)
					say(std::format("{}: objects: {} placed statics, {} tiles rebuilt ({} shapes, {} triangles), {} unchanged ({:.1f} s)", w.editorId, st.refs,
						st.tiles, st.shapes, st.triangles, st.keptTiles, seconds()));
				else
					say(std::format("{}: objects: {} placed statics, {} tiles, {} shapes, {} triangles ({:.1f} s)", w.editorId, st.refs, st.tiles, st.shapes,
						st.triangles, seconds()));
				size_t missingPlacements = 0;
				for (auto& [m, n] : st.missingModels)
					missingPlacements += n;
				if (!st.missingModels.empty())
					say(std::format("  {} LOD models are named but not installed ({} placements left out; listed in the log)", st.missingModels.size(), missingPlacements));
				for (auto& [m, n] : st.missingModels)
					std::fprintf(log, "    missing LOD model meshes\\%s (%zu placements)\n", m.c_str(), n);
				if (!st.missingTextures.empty())
					say(std::format("  {} textures are named but not installed (the LOD model parts using them are left out; listed in the log)", st.missingTextures.size()));
				for (auto& [t, n] : st.missingTextures)
					std::fprintf(log, "    missing texture %s (%zu LOD model parts)\n", t.c_str(), n);
				for (auto& [m, n] : st.missingMaterials)
					std::fprintf(log, "    missing material %s (%zu shapes use their own textures instead)\n", m.c_str(), n);
				if (st.builtPlacements)
					say(std::format("  {} pieces you built in settlements drawn with generated LOD models", st.builtPlacements));
				if (st.swappedPlacements)
					say(std::format("  {} placed objects in their swapped materials (recoloured: {} combinations)", st.swappedPlacements, st.swapCombinations));
				if (st.swapRebuiltPlacements)
					say(std::format("  {} of them drawn with models made from their full models (the swap has no colours for their own LOD models)", st.swapRebuiltPlacements));
				if (st.paletteBaked)
					say(std::format("  {} palette-coloured textures (bricks...) baked to their colours", st.paletteBaked));
				if (st.upgradedPlacements)
					say(std::format("  {} large objects drawn with models made from their full models nearby (instead of their own LOD models)", st.upgradedPlacements));
				if (st.atlasPages)
					say(std::format("  texture sheet: {} textures on {} pages ({} MB{}; up to {} pixels each){}", st.atlasTextures, st.atlasPages,
						(st.atlasBytes + 524288) / 1048576, st.atlasKeptPages ? std::format(" painted, {} pages kept as they were", st.atlasKeptPages) : "", opt.atlasTile,
						st.atlasUnreadable ? std::format(", {} unreadable textures kept their own", st.atlasUnreadable) : ""));
				if (st.grassCards)
					say(std::format("  {} grass billboards of {} kinds of grass ({} rubble/debris kinds left out), {} grass carpet patches", st.grassCards, st.grassKinds,
						st.grassDebrisKinds, st.grassCarpet));
				size_t grassLeftOut = 0;
				for (auto& [m, n] : st.grassUnusable) {
					grassLeftOut += n;
					std::fprintf(log, "    grass model meshes\\%s gave no billboard (%zu spots left out)\n", m.c_str(), n);
				}
				if (grassLeftOut)
					say(std::format("  {} kinds of grass gave no billboard (missing, or nothing to draw: {} spots left out; listed in the log)",
						st.grassUnusable.size(), grassLeftOut));
				if (st.generatedPlacements)
					say(std::format("  {} large objects without a LOD model drawn with generated ones ({} models made, {} full models with nothing to keep, listed in the log)",
						st.generatedPlacements, st.generatedModels, st.generatedEmpty));
				for (const auto& m : st.emptyModels)
					std::fprintf(log, "    full model %s: nothing to keep for LOD (only see-through, decal or unreadable surfaces)\n", m.c_str());
				objectTiles += st.tiles + st.keptTiles;
				emit(objects);
			}
		}
	}
	if (!built && !objectTiles)
		throw std::runtime_error("no LOD tiles written (no worldspace with LOD settings and anything to draw)");
	if (opt.canary || opt.canaryGenerated || opt.canaryBuilt || opt.canaryGrass) {
		files[kCanaryTexture] = pinkDds();
		emit(files);
		say(opt.canary			? "CANARY build: everything distant from this output is drawn pink. Remove it after the test."
			: opt.canaryBuilt	? "CANARY build: what you built in settlements is drawn pink, the rest as normal. Remove it after the test."
			: opt.canaryGrass	? "CANARY build: the grass billboards are drawn pink, the rest as normal. Remove it after the test."
								: "CANARY build: the generated LOD models are drawn pink, the rest as normal. Remove it after the test.");
	}

	const std::string readme = std::format(
		"{}LOD generated by EasyLODF4 {} (the Fallout 4 version of EasyLod / lodlite) from {} active plugins: {} terrain tiles, {} object tiles.\n"
		"Terrain tiles use the installed terrain LOD textures; object tiles use each LOD model's own textures.\n"
		"Install as a mod with priority over other LOD mods (it replaces their terrain and object LOD\n"
		"tiles). Regenerate after changing mods that edit landscape or place objects with LOD.\n",
		opt.canary ? "CANARY TEST BUILD: everything is drawn pink. Uninstall after the test.\n\n"
		: opt.canaryGenerated ? "CANARY TEST BUILD: generated LOD models are drawn pink. Uninstall after the test.\n\n"
		: opt.canaryBuilt	  ? "CANARY TEST BUILD: what you built in settlements is drawn pink. Uninstall after the test.\n\n"
		: opt.canaryGrass	  ? "CANARY TEST BUILD: the grass billboards are drawn pink. Uninstall after the test.\n\n" : "", kVersion, data.plugins().size(), built, objectTiles);
	{
		auto f = createFile(opt.out / kMarker);
		f << readme;
		finishFile(f, opt.out / kMarker);
	}
	if (opt.installPlugin) {
		// the F4SE plugin and where it finds this program: it starts background updates with the
		// window's settings after each save and when the game starts
		std::map<std::string, std::vector<uint8_t>> plugin;
		if (auto dll = readBytes(programDir(nullptr) / "F4SE plugin" / "EasyLODF4.dll"))
			plugin["F4SE\\Plugins\\EasyLODF4.dll"] = std::move(*dll);
		else
			say("note: \"F4SE plugin\\EasyLODF4.dll\" is not next to the program: no background updates");
		const std::string ini = "; written by EasyLODF4 (change the settings in its window)\r\n"
			"Exe=" + pathU8(programDir(nullptr) / "EasyLODF4.exe") + "\r\n"
			"ModFolder=" + pathU8(fs::absolute(opt.out)) + "\r\n"
			"UpdateOnStart=1\r\nUpdateOnSave=1\r\nMinutesBetweenUpdates=3\r\n";
		plugin["F4SE\\Plugins\\EasyLODF4.ini"].assign(ini.begin(), ini.end());
		emit(plugin, true);  // the game holds the DLL while it runs: a new one goes in next time
	}
	const size_t removed = opt.background ? cache.finish([&](const std::string& path) {
		held[path] = 'D';
		return true;
	})
										  : cache.finish();
	if (opt.background && !held.empty()) {
		std::error_code ec;
		fs::create_directories(holding, ec);
		if (!pending::writeList(holding, held))
			throw std::runtime_error("cannot write " + pathU8(holding / "ready.txt"));
		say(std::format("held for the game: {} files in {} (copied into the mod when the game starts or loads a save)", held.size(), pathU8(holding)));
	}
	if (busy)
		say(std::format("  {} files were in use and not written now: the next update writes them", busy));
	if (cache.incremental())
		say(std::format("written: {} ({} files updated, {} unchanged, {} no longer needed removed)", pathU8(opt.out), written, cache.keptCount(), removed));
	else
		say(std::format("written: {} ({} files{})", pathU8(opt.out), written, removed ? std::format(", {} left from an earlier build removed", removed) : ""));
	if (opt.noZip && !opt.background && (cache.newCount() || removed))
		say(std::format("  {} new and {} removed files: if this folder is an installed mod, deploy mods in your mod manager so the game sees them "
						"(changed files show up without it with Vortex's default hardlink deployment)", cache.newCount(), removed));
	if (!opt.noZip) {
		say("writing the zip...");
		ZipWriter zipFile(opt.zip);
		auto* zip = &zipFile;
		// read and compressed on several threads (one at a time took most of a big build)
		const auto files = cache.files();
		std::vector<std::string> unreadable;
		std::mutex unreadableMutex;
		parallelFor(files.size(), opt.threads, [&](size_t i) {
			std::string rel = files[i];
			std::replace(rel.begin(), rel.end(), '\\', '/');
			auto bytes = readBytes(opt.out / u8path(rel));
			if (!bytes) {
				std::lock_guard lock(unreadableMutex);
				unreadable.push_back(rel);
				return;
			}
			zip->add(rel, *bytes);
		});
		if (!unreadable.empty())
			throw std::runtime_error("cannot read back " + pathU8(opt.out / u8path(unreadable.front())));
		zip->add("EasyLODF4-readme.txt", std::span(reinterpret_cast<const uint8_t*>(readme.data()), readme.size()));
		zip->finish();
		say("checking the zip...");
		if (const std::string bad = ZipWriter::verify(opt.zip); !bad.empty())
			say("error: the zip did not read back correctly (" + bad + "). Install the output folder instead: zip its contents yourself, or copy them into a new mod.");
		else
			say("written: " + pathU8(opt.zip) + "  <- install this in Vortex (drag it onto the Mods page)");
	}
	say(std::format("done in {:.1f} s", seconds()));
	return 0;
}

}

namespace {
int buildAll(Options opt, const fs::path& exeDir);
}

int main([[maybe_unused]] int argc, char** argv)
{
#ifdef _WIN32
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
#ifdef _WIN32
	// No options: the window.
	if (args.size() == 1) {
		return fo4::runGui(opt, programDir(argv[0]), [](const Options& o, const std::function<void(const std::string&)>& echo) {
			gEcho = echo;
			const int rc = buildAll(o, programDir(nullptr));
			gEcho = nullptr;
			return rc;
		});
	}
#endif
	// a background update (started by the F4SE plugin, with no console) prints nowhere: its log says it all
	const bool quiet = std::find(args.begin(), args.end(), "--update") != args.end() || std::find(args.begin(), args.end(), "--background") != args.end();
	opt.pause = quiet ? false : useConsole();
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
		else if (a == "--save")
			opt.save = u8path(value());
		else if (a == "--no-save")
			opt.noSave = true;
		else if (a == "--no-settlements")
			opt.noSettlements = true;
		else if (a == "--no-grass")
			opt.noGrass = true;
		else if (a == "--canary-grass")
			opt.canaryGrass = true;
		else if (a == "--grass-spacing")
			opt.grassSpacing = std::clamp(std::stof(value()), 64.0f, 1024.0f);
		else if (a == "--grass-fullness")
			opt.grassFullness = std::clamp(std::stof(value()), 0.1f, 8.0f);
		else if (a == "--grass-height")
			opt.grassHeight = std::clamp(std::stof(value()), 0.5f, 4.0f);
		else if (a == "--grass-debris")
			opt.grassDebris = true;
		else if (a == "--no-grass-carpet")
			opt.noCarpet = true;
		else if (a == "--detail")
			opt.lodDetail = std::clamp(std::stoi(value()), 0, 3);
		else if (a == "--atlas-tile")
			opt.atlasTile = static_cast<uint32_t>(std::clamp(std::stoi(value()), 0, 2048));
		else if (a == "--out")
			opt.out = u8path(value());
		else if (a == "--zip")
			opt.zip = u8path(value());
		else if (a == "--no-zip")
			opt.noZip = true;
		else if (a == "--full")
			opt.full = true;
		else if (a == "--background")
			opt.background = true;
		else if (a == "--update") {
			// a background update (the F4SE plugin): the window's settings, into its mod folder
			const fs::path dir = programDir(nullptr);
			const auto saved = fo4::loadSavedSettings(dir / "EasyLODF4.ini");
			if (saved.modFolder.empty()) {
				std::fprintf(stderr, "--update: no installed mod's folder set in the window\n");
				return 2;
			}
			auto s = saved;
			s.values["test"] = 0;
			const unsigned threads = opt.threads;
			opt = fo4::buildOptions(s, opt, dir);
			opt.threads = threads;
			opt.background = true;
		}
		else if (a == "--cache")
			opt.cacheDir = u8path(value());
		else if (a == "--extract")
			opt.extractList = u8path(value());
		else if (a == "--no-terrain")
			opt.noTerrain = true;
		else if (a == "--no-objects")
			opt.noObjects = true;
		else if (a == "--no-generated")
			opt.noGenerated = true;
		else if (a == "--canary-generated")
			opt.canaryGenerated = true;
		else if (a == "--canary-settlements")
			opt.canaryBuilt = true;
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
	return buildAll(opt, programDir(argv[0]));
}

namespace {

// One build: output paths defaulted next to the program, the log opened, run(), the log closed.
#ifdef _WIN32
bool gameRunning()
{
	HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
	if (snap == INVALID_HANDLE_VALUE)
		return false;
	PROCESSENTRY32W e{};
	e.dwSize = sizeof(e);
	bool found = false;
	for (BOOL ok = Process32FirstW(snap, &e); ok && !found; ok = Process32NextW(snap, &e))
		found = _wcsicmp(e.szExeFile, L"Fallout4.exe") == 0;
	CloseHandle(snap);
	return found;
}
#endif

int buildAll(Options opt, const fs::path& exeDir)
{
#ifdef _WIN32
	// One build at a time (the window and a background update would write the same files).
	HANDLE lock = CreateMutexW(nullptr, FALSE, L"Local\\EasyLODF4.Build");
	if (lock && WaitForSingleObject(lock, opt.background ? 0 : INFINITE) == WAIT_TIMEOUT) {
		CloseHandle(lock);
		return 75;  // busy: the plugin tries again later
	}
	struct Unlock {
		HANDLE h;
		~Unlock()
		{
			if (h) {
				ReleaseMutex(h);
				CloseHandle(h);
			}
		}
	} unlock{lock};
	if (opt.background)
		// below the game, but not Windows' background mode: that throttles disk access and trims
		// memory so hard that an update took minutes instead of seconds while the game ran
		SetPriorityClass(GetCurrentProcess(), BELOW_NORMAL_PRIORITY_CLASS);
	else if (opt.noZip && gameRunning())
		throw std::runtime_error("Fallout 4 is running: quit it before building into the installed mod (the game crashes if a LOD file it is "
								 "loading is rewritten). While you play, the F4SE plugin's background updates handle this.");
#endif
	if (opt.background && !opt.threads)
		opt.threads = std::max(1u, std::thread::hardware_concurrency() / 2);  // leave the game half the cores
	auto echo = [](const std::string& s) {
		if (gEcho)
			gEcho(s);
		else
			std::fprintf(stderr, "%s\n", s.c_str());
	};
	const char* name = !opt.extractList.empty() ? "EasyLODF4 Extract" : opt.canary ? "EasyLODF4 Canary" : opt.canaryGenerated ? "EasyLODF4 Canary Generated" : opt.canaryBuilt ? "EasyLODF4 Canary Settlements" : opt.canaryGrass ? "EasyLODF4 Canary Grass" : "EasyLODF4 Output";
	if (opt.out.empty())
		opt.out = exeDir / name;
	if (opt.zip.empty())
		opt.zip = fs::path(opt.out).concat(".zip");
	if (opt.cacheDir.empty())
		opt.cacheDir = exeDir / "EasyLODF4 Cache";

	int rc = 1;
	// next to the program, wherever the output goes (an installed mod's folder, for an update)
	const fs::path logPath = exeDir / (std::string(name) + ".log");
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
		echo(std::string("error: ") + e.what());
		std::fprintf(log, "error: %s\n", e.what());
	}
	if (log != stderr) {
		std::fclose(log);
		if (gEcho)
			gEcho("log: " + pathU8(logPath));
		else
			std::printf("log: %s\n", pathU8(logPath).c_str());
	}
	if (opt.pause) {
		std::printf("\nPress Enter to close.");
		std::fflush(stdout);
		(void)std::getchar();
	}
	return rc;
}

}
