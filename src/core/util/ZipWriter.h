#pragma once
// A .zip archive written in one pass (deflate; ZIP64 past 4 GiB or 65535 entries, each file under
// 4 GiB), for handing generated files to a mod manager that installs archives (Vortex). Not
// thread-safe.
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <set>
#include <span>
#include <string>
#include <vector>

namespace lodlite {

class ZipWriter {
public:
	// Throws std::runtime_error when the file cannot be created.
	explicit ZipWriter(const std::filesystem::path& path);
	// name: path inside the archive, '/' separated. Throws std::runtime_error past the format's limits.
	void add(const std::string& name, std::span<const uint8_t> data);  // safe from several threads at once
	// Writes the central directory; throws std::runtime_error when the file did not reach the disk.
	void finish();
	// Reads a finished archive back: every entry's local header against the central directory,
	// and its data against its CRC. Empty when sound, else what is wrong.
	static std::string verify(const std::filesystem::path& path);

private:
	struct Entry {
		std::string name;
		uint32_t crc, packed, size;
		uint64_t offset;
		uint16_t method;
		uint32_t attributes;  // Windows: 0x10 folder, 0x20 file (archive), as 7-Zip and Explorer write them
	};
	void writeLocal(Entry e, std::span<const uint8_t> body);
	std::filesystem::path path_;
	std::ofstream out_;
	std::vector<Entry> entries_;
	uint64_t offset_ = 0;
	std::set<std::string> folders_;
	std::mutex mutex_;
};

}
