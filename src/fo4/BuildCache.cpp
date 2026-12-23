#include "BuildCache.h"

#include <unordered_set>
#include <cctype>
#include <limits>

#include "util/Files.h"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <format>

namespace lodlite::fo4 {

namespace fs = std::filesystem;

namespace {

constexpr uint32_t kMagic = 0x4C454643;  // "CFEL"
constexpr uint32_t kFormat = 1;

class Writer {
public:
	explicit Writer(const fs::path& p) : f_(p, std::ios::binary | std::ios::trunc) {}
	template <class T> void pod(const T& v) { f_.write(reinterpret_cast<const char*>(&v), sizeof v); }
	void str(const std::string& s)
	{
		pod(static_cast<uint32_t>(s.size()));
		f_.write(s.data(), static_cast<std::streamsize>(s.size()));
	}
	void key(const TexKey& k)
	{
		str(k.diffuse), str(k.normal), str(k.specular), pod(k.alpha), str(k.palette), pod(k.paletteScale);
	}
	bool ok() { return static_cast<bool>(f_.flush()); }

private:
	std::ofstream f_;
};

class Reader {
public:
	explicit Reader(const fs::path& p) : f_(p, std::ios::binary) {}
	explicit operator bool() const { return static_cast<bool>(f_); }
	template <class T> T pod()
	{
		T v{};
		f_.read(reinterpret_cast<char*>(&v), sizeof v);
		return v;
	}
	std::string str()
	{
		const auto n = pod<uint32_t>();
		if (!f_ || n > (64u << 20)) {
			f_.setstate(std::ios::failbit);
			return {};
		}
		std::string s(n, '\0');
		f_.read(s.data(), n);
		return s;
	}
	TexKey key()
	{
		TexKey k;
		k.diffuse = str(), k.normal = str(), k.specular = str(), k.alpha = pod<bool>(), k.palette = str(), k.paletteScale = pod<float>();
		return k;
	}
	bool header(uint64_t settings)
	{
		return pod<uint32_t>() == kMagic && pod<uint32_t>() == kFormat && pod<uint64_t>() == settings && static_cast<bool>(f_);
	}

private:
	std::ifstream f_;
};

fs::path target(const fs::path& out, const std::string& dataPath)
{
	std::string rel = dataPath;
	std::replace(rel.begin(), rel.end(), '\\', '/');
	return out / u8path(rel);
}

}

uint64_t hashBytes(const void* data, size_t n)
{
	// FNV-1a over 8-byte words (with the tail byte-wise): fast enough for gigabytes of output.
	uint64_t h = 1469598103934665603ull;
	const auto* p = static_cast<const unsigned char*>(data);
	size_t i = 0;
	for (; i + 8 <= n; i += 8) {
		uint64_t w;
		std::memcpy(&w, p + i, 8);
		h = (h ^ w) * 1099511628211ull;
		h ^= h >> 29;
	}
	for (; i < n; ++i)
		h = (h ^ p[i]) * 1099511628211ull;
	return h ^ n;
}

BuildCache::BuildCache(const fs::path& cacheRoot, const fs::path& out, uint64_t settings, bool full) : out_(out), settings_(settings)
{
	std::error_code ec;
	fs::path canon = fs::absolute(out, ec);
	if (fs::path c = fs::weakly_canonical(canon, ec); !ec)
		canon = c;
	canon = canon.lexically_normal();
	if (!canon.has_filename())
		canon = canon.parent_path();  // "...\\Output\\" and "...\\Output" are the same folder
	std::string key = pathU8(canon);
	std::transform(key.begin(), key.end(), key.begin(), [](unsigned char c) { return c == '\\' ? '/' : static_cast<char>(std::tolower(c)); });
	dir_ = cacheRoot / std::format("{:016x}", hashBytes(key.data(), key.size()));
	if (full)
		return;
	Reader m(dir_ / "manifest.bin");
	if (!m || !m.header(settings_))
		return;
	const auto n = m.pod<uint64_t>();
	for (uint64_t i = 0; i < n && m; ++i) {
		std::string path = m.str();
		Entry e;
		e.hash = m.pod<uint64_t>();
		e.size = m.pod<uint64_t>();
		previous_[std::move(path)] = e;
	}
	if (!m) {
		previous_.clear();
		return;
	}
	incremental_ = true;
	if (Reader s(dir_ / "models.bin"); s && s.header(settings_)) {
		const auto count = s.pod<uint64_t>();
		for (uint64_t i = 0; i < count && s; ++i) {
			std::string key = s.str();
			ModelSummary sum;
			sum.missing = s.pod<bool>();
			sum.empty = s.pod<bool>();
			sum.digest = s.pod<uint64_t>();
			const auto t = s.pod<uint32_t>();
			for (uint32_t k = 0; k < t && s; ++k) {
				TexKey tk = s.key();
				sum.textures.push_back({std::move(tk), s.pod<bool>()});
			}
			const auto d = s.pod<uint32_t>();
			for (uint32_t k = 0; k < d && s; ++k) {
				std::string p = s.str();
				sum.deps.push_back({std::move(p), s.pod<uint64_t>()});
			}
			if (s)
				summaries_[std::move(key)] = std::move(sum);
		}
		if (!s)
			summaries_.clear();
	}
	if (Reader a(dir_ / "atlas.bin"); a && a.header(settings_)) {
		const auto count = a.pod<uint32_t>();
		for (uint32_t i = 0; i < count && a; ++i) {
			std::string world = a.str();
			AtlasLayout l;
			l.tile = a.pod<uint32_t>();
			l.pages = a.pod<uint32_t>();
			const auto slots = a.pod<uint64_t>();
			for (uint64_t k = 0; k < slots && a; ++k) {
				TexKey tk = a.key();
				TexSlot s;
				s.page = a.pod<uint32_t>();
				for (float& f : s.rect)
					f = a.pod<float>();
				l.slots[std::move(tk)] = {s, a.pod<uint64_t>()};
			}
			if (a)
				atlases_[std::move(world)] = std::move(l);
		}
		if (!a)
			atlases_.clear();
	}
}

bool BuildCache::unchanged(const std::string& path, uint64_t h)
{
	std::lock_guard lock(mutex_);
	auto it = previous_.find(path);
	if (it == previous_.end() || it->second.hash != h)
		return false;
	std::error_code ec;
	const auto size = fs::file_size(location(path), ec);
	if (ec || size != it->second.size)
		return false;
	current_[path] = it->second;
	++kept_;
	return true;
}

bool BuildCache::keep(const std::string& path)
{
	std::lock_guard lock(mutex_);
	auto it = previous_.find(path);
	if (it == previous_.end())
		return false;
	std::error_code ec;
	const auto size = fs::file_size(location(path), ec);
	if (ec || size != it->second.size)
		return false;
	current_[path] = it->second;
	++kept_;
	return true;
}

void BuildCache::written(const std::string& path, uint64_t h, uint64_t size)
{
	std::lock_guard lock(mutex_);
	current_[path] = {h, size};
	++written_;
	new_ += !previous_.contains(path);
}

void BuildCache::setInputDigest(const std::string& path, uint64_t h)
{
	std::lock_guard lock(mutex_);
	pending_[path] = h;
}

std::optional<uint64_t> BuildCache::inputDigest(const std::string& path)
{
	std::lock_guard lock(mutex_);
	auto it = pending_.find(path);
	if (it == pending_.end())
		return std::nullopt;
	const uint64_t h = it->second;
	pending_.erase(it);
	return h;
}

std::optional<ModelSummary> BuildCache::summary(const std::string& key, const vfs::AssetSource& assets)
{
	ModelSummary s;
	{
		std::lock_guard lock(mutex_);
		auto it = summaries_.find(key);
		if (it == summaries_.end())
			return std::nullopt;
		s = it->second;
	}
	for (const auto& [path, stamp] : s.deps)
		if (assets.stamp(path) != stamp)
			return std::nullopt;
	return s;
}

void BuildCache::putSummary(const std::string& key, ModelSummary s)
{
	std::lock_guard lock(mutex_);
	summaries_[key] = std::move(s);
}

std::optional<AtlasLayout> BuildCache::atlas(const std::string& world) const
{
	std::lock_guard lock(mutex_);
	auto it = atlases_.find(world);
	if (it == atlases_.end())
		return std::nullopt;
	return it->second;
}

void BuildCache::putAtlas(const std::string& world, AtlasLayout layout)
{
	std::lock_guard lock(mutex_);
	atlases_[world] = std::move(layout);
}

std::vector<std::string> BuildCache::files() const
{
	std::lock_guard lock(mutex_);
	std::vector<std::string> v;
	v.reserve(current_.size());
	for (const auto& [p, e] : current_)
		v.push_back(p);
	return v;
}

fs::path BuildCache::location(const std::string& path) const
{
	if (!holding_.empty() && held_.contains(path))
		return target(holding_, path);
	return target(out_, path);
}

void BuildCache::hold(const fs::path& folder, const std::set<std::string>& paths)
{
	std::lock_guard lock(mutex_);
	holding_ = folder;
	held_ = paths;
}

void BuildCache::adopt(const std::string& path)
{
	std::lock_guard lock(mutex_);
	previous_.try_emplace(path, Entry{0, std::numeric_limits<uint64_t>::max()});
}

size_t BuildCache::finish(const std::function<bool(const std::string& path)>& remove)
{
	std::lock_guard lock(mutex_);
	size_t deleted = 0;
	std::error_code ec;
	// Windows file names ignore case: a file built again under another case is the same file.
	auto folded = [](std::string s) {
		std::transform(s.begin(), s.end(), s.begin(), [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
		return s;
	};
	std::unordered_set<std::string> made;
	for (const auto& [path, e] : current_)
		made.insert(folded(path));
	for (const auto& [path, e] : previous_)
		if (!made.contains(folded(path)) && (remove ? remove(path) : fs::remove(target(out_, path), ec)))
			++deleted;
	fs::create_directories(dir_, ec);
	{
		Writer m(dir_ / "manifest.tmp");
		m.pod(kMagic), m.pod(kFormat), m.pod(settings_);
		m.pod(static_cast<uint64_t>(current_.size()));
		for (const auto& [path, e] : current_)
			m.str(path), m.pod(e.hash), m.pod(e.size);
		if (!m.ok())
			return deleted;
	}
	{
		Writer s(dir_ / "models.tmp");
		s.pod(kMagic), s.pod(kFormat), s.pod(settings_);
		s.pod(static_cast<uint64_t>(summaries_.size()));
		for (const auto& [key, sum] : summaries_) {
			s.str(key), s.pod(sum.missing), s.pod(sum.empty), s.pod(sum.digest);
			s.pod(static_cast<uint32_t>(sum.textures.size()));
			for (const auto& [k, sheet] : sum.textures)
				s.key(k), s.pod(sheet);
			s.pod(static_cast<uint32_t>(sum.deps.size()));
			for (const auto& [p, stamp] : sum.deps)
				s.str(p), s.pod(stamp);
		}
		s.ok();
	}
	{
		Writer a(dir_ / "atlas.tmp");
		a.pod(kMagic), a.pod(kFormat), a.pod(settings_);
		a.pod(static_cast<uint32_t>(atlases_.size()));
		for (const auto& [world, l] : atlases_) {
			a.str(world), a.pod(l.tile), a.pod(l.pages);
			a.pod(static_cast<uint64_t>(l.slots.size()));
			for (const auto& [k, v] : l.slots) {
				a.key(k), a.pod(v.first.page);
				for (float f : v.first.rect)
					a.pod(f);
				a.pod(v.second);
			}
		}
		a.ok();
	}
	for (const char* name : {"models", "atlas", "manifest"})  // the manifest last: it vouches for the rest
		fs::rename(dir_ / (std::string(name) + ".tmp"), dir_ / (std::string(name) + ".bin"), ec);
	return deleted;
}

}
