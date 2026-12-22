#pragma once
// Fallout 4 archive (BA2 "BTDX" v1 original, v7/v8 next-gen; GNRL general and DX10 texture
// archives, zlib or stored). Read-only. A DX10 entry reads back as a whole .dds: the archive keeps
// only the texture's pixel data, so the DDS header is rebuilt from the entry's record.
#include "util/MappedFile.h"

#include <filesystem>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace lodlite::vfs {

class Ba2 {
public:
	static std::optional<Ba2> open(const std::filesystem::path& path);

	const std::string& name() const { return name_; }
	bool textures() const { return textures_; }
	bool contains(const std::string& normalized) const { return files_.contains(normalized); }
	std::optional<std::vector<uint8_t>> read(const std::string& normalized) const;
	size_t fileCount() const { return files_.size(); }
	template <class Fn>
	void forEachName(Fn&& fn) const
	{
		for (auto& [name, e] : files_)
			fn(name);
	}

	// Fallout 4's archive hash (CRC-32 of the lowercased text, initial value 0, no final xor): the
	// name hash is over the file name without extension, the folder hash over the folder path.
	static uint32_t hash(std::string_view lowered);

private:
	struct Chunk {
		uint64_t offset;
		uint32_t packed;  // 0: stored
		uint32_t size;
	};
	struct Texture {
		uint16_t width, height;
		uint8_t mips, format, flags;  // format: DXGI_FORMAT; flags bit 0: cube map
	};
	struct Entry {
		uint32_t firstChunk;
		uint32_t chunkCount;
		uint32_t texture;  // index into textures_, or kNoTexture
	};
	static constexpr uint32_t kNoTexture = ~0u;

	std::string name_;
	MappedFile file_;
	bool textures_ = false;
	std::vector<Chunk> chunks_;
	std::vector<Texture> textureInfo_;
	std::unordered_map<std::string, Entry> files_;
};

// The 128- or 148-byte header of a .dds holding a texture of this DXGI format: legacy FourCC or
// bit masks for the formats every tool reads that way, the DX10 extension for the rest.
std::vector<uint8_t> ddsHeader(uint32_t dxgiFormat, uint32_t width, uint32_t height, uint32_t mips, bool cubemap);

}
