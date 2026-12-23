#pragma once
// What the last build of an output folder was made from, so a rebuild redoes only what changed
// (a settlement built, a quest moved on, a mod updated): each output file with a digest of its
// inputs, digests of the LOD models it used (with the files they were read from), and the
// texture sheet layout of each worldspace. Kept outside the output folder (it is installed as a
// mod), under <cache>\<digest of the output folder's path>.
#include "TexAtlas.h"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace lodlite::fo4 {

// FNV-1a, 64 bits.
struct Hasher {
	uint64_t h = 1469598103934665603ull;
	void bytes(const void* data, size_t n)
	{
		const auto* p = static_cast<const unsigned char*>(data);
		for (size_t i = 0; i < n; ++i)
			h = (h ^ p[i]) * 1099511628211ull;
	}
	template <class T> void add(const T& v) { bytes(&v, sizeof v); }
	void str(std::string_view s)
	{
		add(s.size());
		bytes(s.data(), s.size());
	}
};
uint64_t hashBytes(const void* data, size_t n);

// A LOD model (with one material swap) as tiles use it: enough to tell whether a tile changed and
// which textures go in the sheet, without loading the model again.
struct ModelSummary {
	bool missing = false, empty = false;
	uint64_t digest = 0;                                  // of its parts: looks, UVs, geometry
	std::vector<std::pair<TexKey, bool>> textures;        // each part's texture, and whether it can go in the sheet
	std::vector<std::pair<std::string, uint64_t>> deps;   // files it was made from, with their stamps
};

class BuildCache {
public:
	// settings: everything that changes what any file looks like (version, detail, sheet, grass...);
	// a different value means a full rebuild. full: ignore what was built before.
	BuildCache(const std::filesystem::path& cacheRoot, const std::filesystem::path& out, uint64_t settings, bool full);

	// The last build of this folder can be built on (same settings, its manifest read).
	bool incremental() const { return incremental_; }

	// An output file whose inputs digest to h: true when the last build wrote it from the same
	// inputs and it is still there as written (then it is kept; nothing to write).
	bool unchanged(const std::string& path, uint64_t h);
	// A file written now, from inputs digesting to h.
	void written(const std::string& path, uint64_t h, uint64_t size);
	// The digest a builder gave a file it hands over (instead of a digest of its bytes).
	void setInputDigest(const std::string& path, uint64_t h);
	std::optional<uint64_t> inputDigest(const std::string& path);
	// A file of the last build kept as it is (no inputs to compare: e.g. a texture sheet page the
	// sheet's layout still uses). False when it is gone.
	bool keep(const std::string& path);

	// Model summaries still valid (every file they were made from has the same stamp).
	std::optional<ModelSummary> summary(const std::string& key, const vfs::AssetSource& assets);
	void putSummary(const std::string& key, ModelSummary s);

	std::optional<AtlasLayout> atlas(const std::string& world) const;
	void putAtlas(const std::string& world, AtlasLayout layout);

	// Every file of this build, kept or written (Data-relative paths).
	std::vector<std::string> files() const;
	size_t keptCount() const { return kept_; }
	size_t writtenCount() const { return written_; }
	size_t newCount() const { return new_; }  // written now and not by the last build: a mod manager must deploy them

	// Deletes what the last build wrote and this one did not, and saves the cache.
	// Returns the number of files deleted.
	// remove: how a file no longer made goes (default: deleted now); true when it went.
	size_t finish(const std::function<bool(const std::string& path)>& remove = {});
	// A file already in the folder that the last build (unknown to the cache) made: overwritten in
	// place if built again (an installed mod's hardlinks stay intact), removed at the end if not.
	void adopt(const std::string& path);
	// Files a background update made that are held back (not in the folder yet): compared there.
	void hold(const std::filesystem::path& folder, const std::set<std::string>& paths);

private:
	std::filesystem::path dir_, out_;
	uint64_t settings_;
	bool incremental_ = false;
	struct Entry {
		uint64_t hash = 0, size = 0;
	};
	std::map<std::string, Entry> previous_, current_;
	std::filesystem::path holding_;
	std::set<std::string> held_;
	std::filesystem::path location(const std::string& path) const;
	std::unordered_map<std::string, uint64_t> pending_;
	std::unordered_map<std::string, ModelSummary> summaries_;
	std::map<std::string, AtlasLayout> atlases_;
	size_t kept_ = 0, written_ = 0, new_ = 0;
	mutable std::mutex mutex_;
};

}
