// ba2_tool <archive.ba2> [out dir]: lists an archive and reads every entry; with an out dir,
// extracts them there (names as stored, lowercased). Exit code 1 when any entry fails to read.
#include "vfs/Ba2.h"

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <vector>

using lodlite::vfs::Ba2;

int main(int argc, char** argv)
{
	if (argc < 2) {
		std::fprintf(stderr, "usage: ba2_tool <archive.ba2> [out dir]\n");
		return 2;
	}
	auto a = Ba2::open(argv[1]);
	if (!a) {
		std::fprintf(stderr, "not a readable Fallout 4 BA2: %s\n", argv[1]);
		return 1;
	}
	std::vector<std::string> names;
	a->forEachName([&](const std::string& n) { names.push_back(n); });
	std::sort(names.begin(), names.end());
	size_t failed = 0, bytes = 0;
	for (auto& n : names) {
		auto data = a->read(n);
		if (!data) {
			++failed;
			std::fprintf(stderr, "FAILED %s\n", n.c_str());
			continue;
		}
		bytes += data->size();
		if (argc > 2) {
			std::string rel = n;
			std::replace(rel.begin(), rel.end(), '\\', '/');
			std::filesystem::path p = std::filesystem::path(argv[2]) / rel;
			std::filesystem::create_directories(p.parent_path());
			std::ofstream(p, std::ios::binary).write(reinterpret_cast<const char*>(data->data()), std::streamsize(data->size()));
		}
	}
	std::printf("%s: %s, %zu files, %zu bytes read, %zu failed\n", a->name().c_str(), a->textures() ? "DX10" : "GNRL", names.size(), bytes, failed);
	return failed ? 1 : 0;
}
