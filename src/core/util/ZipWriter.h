#pragma once
// A .zip archive written in one pass (deflate, no ZIP64: under 4 GiB and 65535 entries), for
// handing generated files to a mod manager that installs archives (Vortex). Not thread-safe.
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <span>
#include <string>
#include <vector>

namespace lodlite {

class ZipWriter {
public:
	// Throws std::runtime_error when the file cannot be created.
	explicit ZipWriter(const std::filesystem::path& path);
	// name: path inside the archive, '/' separated. Throws std::runtime_error past the format's limits.
	void add(const std::string& name, std::span<const uint8_t> data);
	// Writes the central directory; throws std::runtime_error when the file did not reach the disk.
	void finish();

private:
	struct Entry {
		std::string name;
		uint32_t crc, packed, size, offset;
		uint16_t method;
	};
	std::filesystem::path path_;
	std::ofstream out_;
	std::vector<Entry> entries_;
	uint64_t offset_ = 0;
};

}
